#include "codegen/foreign_input.hh"
#include "target/options.hh"
#include "target/triple.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <llvm/ADT/STLExtras.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/Binary.h>
#include <llvm/Object/IRObjectFile.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Object/SymbolicFile.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/utility.hh>

#include "codegen/error.hh"
#include "codegen/linker.hh"
#include "codegen/llvm_lowering.hh"
#include "codegen/llvm_optimizer.hh"
#include "codegen/opt_level.hh"
#include "codegen/runtime_libcalls.hh"
#include "codegen/soft_f80.hh"
#include "codegen/target.hh"
#include "codegen/wide_int_arith.hh"
#include "support/string_utils.hh"

namespace ghoti::codegen {

namespace {

using namespace std::string_view_literals;

// The backend names a module's assembly this way in what it reports
constexpr std::string_view MODULE_ASM_NAME{"<inline asm>"};

// Source another compiler builds, by extension, and what to call it
struct foreign_language {
    std::string_view extension;
    std::string_view name;
};

constexpr std::array FOREIGN_LANGUAGES{
    foreign_language{".h", "a C header"},
    foreign_language{".cc", "C++"},
    foreign_language{".cpp", "C++"},
    foreign_language{".cxx", "C++"},
    foreign_language{".hpp", "a C++ header"},
    foreign_language{".m", "Objective-C"},
    foreign_language{".mm", "Objective-C++"},
    foreign_language{".rs", "Rust"},
    foreign_language{".zig", "Zig"},
    foreign_language{".go", "Go"},
    foreign_language{".asm", "MASM or NASM assembly"},
};

[[nodiscard]] auto lower_extension(const std::filesystem::path& path) -> std::string {
    auto ext{path.extension().string()};
    stdx::string::inplace_lower(ext);
    return ext;
}

// `libz.so.1.3`: a shared library's name with its version after it
[[nodiscard]] auto is_versioned_shared_library(const std::filesystem::path& path) -> bool {
    const auto name{path.filename().string()};
    const auto at{name.find(".so.")};
    if (at == std::string::npos) { return false; }
    return std::ranges::all_of(std::string_view{name}.substr(at + 4),
                               [](char c) { return (c >= '0' && c <= '9') || c == '.'; });
}

[[nodiscard]] auto read_file(const std::filesystem::path& path)
    -> stdx::result<std::string, diagnostic> {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        return make_codegen_err(fmt::format("could not read '{}'", path.generic_string()),
                                error::MODULE_LOAD_ERROR);
    }
    return string_utils::read_stream(in);
}

// A file's assembly is the module-level `asm` of an empty module, read by the backend's assembler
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

// Reads an IR file and gives it the target's layout, legalizing rewrites and optimization level
[[nodiscard]] auto load_ir(const std::filesystem::path& input_path,
                           llvm::LLVMContext&           context,
                           llvm::TargetMachine&         target_machine,
                           const optimizer_options&     opt_options)
    -> stdx::result<stdx::box<llvm::Module>, diagnostic> {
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

    TRY(soften_f80(*mod));
    expand_wide_int_arith(*mod);
    if (opt_options.level != target::opt_level::O0) {
        optimizer_options opts{opt_options};
        opts.target_machine = &target_machine;
        llvm_optimizer optimizer{context};
        TRY(optimizer.optimize(*mod, opts));
        expand_wide_int_arith(*mod);
    }
    return stdx::box<llvm::Module>{mod.release()};
}

// Calls `visit` on each object, archive, or LLVM bc in `path`. False when it is none of those
template <typename Visit>
[[nodiscard]] auto each_object(const std::filesystem::path& path, Visit&& visit) -> bool {
    // Bitcode, which LTO links, is only read in a context of its own
    llvm::LLVMContext context;
    auto              binary{llvm::object::createBinary(path.string(), &context)};
    if (!binary) {
        llvm::consumeError(binary.takeError());
        return false;
    }
    if (const auto* object{llvm::dyn_cast<llvm::object::SymbolicFile>(binary->getBinary())}) {
        visit(*object);
        return true;
    }
    const auto* archive{llvm::dyn_cast<llvm::object::Archive>(binary->getBinary())};
    if (archive == nullptr) { return false; }

    bool        readable{true};
    llvm::Error problem{llvm::Error::success()};
    for (const auto& child : archive->children(problem)) {
        auto member{child.getAsBinary(&context)};
        if (!member) {
            llvm::consumeError(member.takeError());
            readable = false;
            continue;
        }
        if (const auto* object{llvm::dyn_cast<llvm::object::SymbolicFile>(member->get())}) {
            visit(*object);
        } else {
            readable = false;
        }
    }
    if (problem) {
        llvm::consumeError(std::move(problem));
        return false;
    }
    return readable;
}

// Calls `each` with the name of every symbol `file` defines globally, or leaves undefined
template <typename Each>
auto each_symbol(const llvm::object::SymbolicFile& file, bool undefined, Each&& each) -> void {
    for (const auto& symbol : file.symbols()) {
        auto flags{symbol.getFlags()};
        if (!flags) {
            llvm::consumeError(flags.takeError());
            continue;
        }
        const bool is_undefined{(*flags & llvm::object::BasicSymbolRef::SF_Undefined) != 0};
        if (is_undefined != undefined) { continue; }
        if (!undefined && (*flags & llvm::object::BasicSymbolRef::SF_Global) == 0) { continue; }
        std::string              name;
        llvm::raw_string_ostream out{name};
        if (auto failed{symbol.printName(out)}) {
            llvm::consumeError(std::move(failed));
            continue;
        }
        each(std::string_view{name});
    }
}

// Whether `file` holds thread-local data: a COFF `.tls` section, or a `thread_local` global
[[nodiscard]] auto holds_thread_locals(const llvm::object::SymbolicFile& file) -> bool {
    if (const auto* ir{llvm::dyn_cast<llvm::object::IRObjectFile>(&file)}) {
        return llvm::any_of(ir->modules(), [](const llvm::Module& mod) {
            return llvm::any_of(mod.globals(), [](const llvm::GlobalVariable& global) {
                return global.isThreadLocal();
            });
        });
    }
    const auto* object{llvm::dyn_cast<llvm::object::ObjectFile>(&file)};
    if (object == nullptr) { return false; }
    return llvm::any_of(object->sections(), [](const llvm::object::SectionRef& section) {
        auto name{section.getName()};
        if (!name) {
            llvm::consumeError(name.takeError());
            return false;
        }
        return *name == ".tls" || name->starts_with(".tls$");
    });
}

} // namespace

auto defines_symbol(gsl::span<const std::filesystem::path> objects,
                    const llvm::Triple&                    triple,
                    std::string_view                       symbol) -> stdx::option<bool> {
    bool found{false};
    bool all_read{true};
    for (const auto& path : objects) {
        const bool read{each_object(path, [&](const llvm::object::SymbolicFile& file) {
            each_symbol(file, false, [&](std::string_view written) {
                found = found || strip_global_prefix(triple, written) == symbol;
            });
        })};
        all_read = all_read && read;
    }
    if (found) { return true; }
    return all_read ? stdx::option<bool>{false} : stdx::none;
}

auto undefined_symbols(const std::filesystem::path& object) -> std::vector<std::string> {
    std::vector<std::string> names;
    DISCARD(each_object(object, [&](const llvm::object::SymbolicFile& file) {
        each_symbol(file, true, [&](std::string_view name) { names.emplace_back(name); });
    }));
    return names;
}

auto unresolved_symbols(gsl::span<const std::filesystem::path> objects, const llvm::Triple& triple)
    -> std::vector<unresolved_symbol> {
    ankerl::unordered_dense::set<std::string> defined;
    std::vector<unresolved_symbol>            wanted;
    for (const auto& path : objects) {
        DISCARD(each_object(path, [&](const llvm::object::SymbolicFile& file) {
            each_symbol(file, false, [&](std::string_view name) {
                defined.emplace(strip_global_prefix(triple, name));
            });
            each_symbol(file, true, [&](std::string_view name) {
                wanted.emplace_back<unresolved_symbol>(
                    {path, std::string{strip_global_prefix(triple, name)}});
            });
        }));
    }
    std::erase_if(wanted,
                  [&](const unresolved_symbol& symbol) { return defined.contains(symbol.name); });
    return wanted;
}

auto uses_thread_locals(gsl::span<const std::filesystem::path> objects) -> bool {
    bool found{false};
    for (const auto& path : objects) {
        DISCARD(each_object(path, [&](const llvm::object::SymbolicFile& file) {
            found = found || holds_thread_locals(file);
        }));
        if (found) { return true; }
    }
    return false;
}

auto input_kind_of(const std::filesystem::path& path) -> input_kind {
    // Only the capital tells preprocessed assembly from plain
    if (path.extension() == ".S") { return input_kind::PREPROCESSED_ASSEMBLY; }
    const auto ext{lower_extension(path)};
    if (ext == ".o" || ext == ".obj") { return input_kind::OBJECT; }
    if (ext == ".a" || ext == ".lib") { return input_kind::ARCHIVE; }
    if (ext == ".so" || ext == ".dylib" || ext == ".dll" || ext == ".tbd" ||
        is_versioned_shared_library(path)) {
        return input_kind::SHARED_LIBRARY;
    }
    if (ext == ".s") { return input_kind::ASSEMBLY; }
    if (ext == ".ll" || ext == ".bc") { return input_kind::LLVM_IR; }
    if (ext == ".c") { return input_kind::C_SOURCE; }
    if (std::ranges::contains(FOREIGN_LANGUAGES, ext, &foreign_language::extension)) {
        return input_kind::FOREIGN_SOURCE;
    }
    return input_kind::GHOTI;
}

auto refused_input(const std::filesystem::path& path, input_kind kind)
    -> stdx::option<std::string> {
    if (kind == input_kind::PREPROCESSED_ASSEMBLY) {
        return fmt::format("'{}' needs a C preprocessor, which assembly isn't run through; "
                           "preprocess it and pass the '.s' file",
                           path.generic_string());
    }
    if (kind != input_kind::FOREIGN_SOURCE) { return stdx::none; }
    const auto language{
        std::ranges::find(FOREIGN_LANGUAGES, lower_extension(path), &foreign_language::extension)};
    return fmt::format("'{}' is {}, which ghoti doesn't compile; build it with its own compiler "
                       "and pass the object",
                       path.generic_string(),
                       language != FOREIGN_LANGUAGES.end() ? language->name : "foreign source"sv);
}

auto compile_foreign_input(const std::filesystem::path&  input_path,
                           input_kind                    kind,
                           const target::target_options& target_opts,
                           const optimizer_options&      opt_options,
                           const std::filesystem::path&  output_path)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    auto target_machine{TRY(create_target_machine(target_opts))};
    if (kind == input_kind::ASSEMBLY) { return assemble(input_path, *target_machine, output_path); }
    if (kind != input_kind::LLVM_IR) {
        return make_codegen_err(
            fmt::format("'{}' is not assembly or LLVM IR", input_path.generic_string()),
            error::MODULE_LOAD_ERROR);
    }
    llvm::LLVMContext context;
    auto              mod{TRY(load_ir(input_path, context, *target_machine, opt_options))};
    return emit_object_file(*mod, *target_machine, output_path, false);
}

auto foreign_input_dump(const std::filesystem::path&  input_path,
                        const target::target_options& target_opts,
                        const optimizer_options&      opt_options,
                        foreign_dump what) -> stdx::result<std::string, diagnostic> {
    PROFILE_FUNCTION();
    auto              target_machine{TRY(create_target_machine(target_opts))};
    llvm::LLVMContext context;
    auto              mod{TRY(load_ir(input_path, context, *target_machine, opt_options))};
    switch (what) {
    case foreign_dump::ASSEMBLY:     return emit_asm_string(*mod, *target_machine, false);
    case foreign_dump::LLVM_BITCODE: {
        std::string              bitcode;
        llvm::raw_string_ostream out{bitcode};
        llvm::WriteBitcodeToFile(*mod, out);
        out.flush();
        return bitcode;
    }
    case foreign_dump::LLVM_IR: break;
    }
    return llvm_lowering::to_ir_string(*mod);
}

auto add_input_compiler_rt(extra_linker_options&                  linker_opts,
                           const target::target_options&          target_opts,
                           gsl::span<const std::filesystem::path> objects)
    -> stdx::result<void, diagnostic> {
    if (!linker_opts.compiler_rt) { return {}; }
    for (const auto& object : objects) {
        if (linker_opts.builtins) { return {}; }
        auto archive{linker_opts.compiler_rt->builder->resolve(
            target_opts, object, *linker_opts.compiler_rt)};
        if (!archive) {
            if (archive.error().get_error() == error::OBJECT_READ_FAILED) { continue; }
            return stdx::err{archive.error()};
        }
        linker_opts.builtins = *archive;
    }
    return {};
}

auto entry_symbol_of(stdx::option<std::string_view> triple_str) -> std::string_view {
    return target::resolve_target_triple(triple_str).isOSLinux() ? "_start"sv : "main"sv;
}

auto link_objects(gsl::span<const std::filesystem::path> objects,
                  const std::filesystem::path&           output_path,
                  output_type                            type,
                  const target::target_options&          target_opts,
                  const extra_linker_options& linker_opts) -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    if (objects.empty()) {
        return make_codegen_err("there is nothing to link", error::LINKING_FAILED);
    }
    if (type == output_type::STATIC_LIBRARY) {
        return create_static_library(output_path, objects, target_opts);
    }
    if (type == output_type::OBJECT) { return link_relocatable(objects, output_path, target_opts); }

    // Nothing here brings ghoti's entry code, and a linker only warns when there is no entry
    if (type == output_type::EXECUTABLE) {
        const auto triple{target::resolve_target_triple(target_opts.triple_str)};
        const auto entry{entry_symbol_of(target_opts.triple_str)};
        if (defines_symbol(objects, triple, entry) == false) {
            return make_codegen_err(
                fmt::format("none of the inputs defines '{}', where a program for '{}' starts; "
                            "with no ghoti source there is no entry code, so an input has to "
                            "bring it",
                            entry,
                            triple.str()),
                error::LINKING_FAILED);
        }
    }

    auto effective{linker_opts};
    // With no ghoti entry code among them, a Windows program starts at the inputs' own `main`
    if (type == output_type::EXECUTABLE &&
        target::resolve_target_triple(target_opts.triple_str).isOSWindows()) {
        effective.entry = std::string{entry_symbol_of(target_opts.triple_str)};
    }
    TRY(add_input_compiler_rt(effective, target_opts, objects));
    std::vector<std::filesystem::path> rest{objects.begin() + 1, objects.end()};
    effective.objects = rest;
    if (type == output_type::DYNAMIC_LIBRARY) {
        return link_dynamic_library(objects.front(), output_path, target_opts, effective);
    }
    return link_executable(objects.front(), output_path, target_opts, effective);
}

} // namespace ghoti::codegen
