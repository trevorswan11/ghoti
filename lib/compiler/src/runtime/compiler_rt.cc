#include "compiler/runtime/compiler_rt.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <ostream>
#include <random>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <llvm/Object/Archive.h>
#include <llvm/Object/Binary.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/codegen/backend.hh"
#include "compiler/codegen/error.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/runtime_libcalls.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/module.hh"
#include "compiler/module/file_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/cfg_evaluator.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/sema.hh"
#include "support/diagnostic.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"

namespace ghoti::runtime {

namespace {

// One archive per distinct code-generation setup; `error` is kept so a broken compiler_rt is
// reported on every link rather than only the first
struct archive_entry {
    stdx::option<std::filesystem::path> archive{};
    stdx::option<codegen::diagnostic>   error{};
};

struct archive_memo {
    std::mutex                                               mutex;
    stdx::nullable_box<tempdir>                              dir;
    ankerl::unordered_dense::map<std::string, archive_entry> entries;
    usize                                                    builds{0};
};

[[nodiscard]] auto memo() -> archive_memo& {
    static archive_memo instance;
    return instance;
}

[[nodiscard]] auto memo_key(const codegen::target_options& target_opts,
                            const llvm::Triple&            triple,
                            const std::filesystem::path&   root) -> std::string {
    const auto reloc{target_opts.reloc ? static_cast<i32>(*target_opts.reloc) : -1};
    const auto code{target_opts.code ? static_cast<i32>(*target_opts.code) : -1};
    return fmt::format("{}|{}|{}|{}|{}|{}",
                       triple.str(),
                       target_opts.cpu,
                       target_opts.features,
                       reloc,
                       code,
                       root.string());
}

// A file's size and write time before its path, which change when it is edited
[[nodiscard]] auto stamp_line(const std::filesystem::path& file) -> std::string {
    std::error_code size_ec;
    std::error_code time_ec;
    const auto      size{std::filesystem::file_size(file, size_ec)};
    const auto stamp{std::filesystem::last_write_time(file, time_ec).time_since_epoch().count()};
    return fmt::format("{}|{}|{}", size_ec ? 0 : size, time_ec ? 0 : stamp, file.generic_string());
}

// One archive per setup and compiler, whose sources are checked against the list beside it
[[nodiscard]] auto cached_name(const std::string& key) -> std::string {
    string_utils::digest d;
    d.add(key).add(stamp_line(self_exe_path()));
    return fmt::format("compiler_rt-{:016x}.a", d.value());
}

// Where the stamps of what an archive was built from are kept
[[nodiscard]] auto sources_list(const std::filesystem::path& archive) -> std::filesystem::path {
    auto list{archive};
    list += ".sources";
    return list;
}

// Whether every file an archive was built from is as it was then
[[nodiscard]] auto is_current(const std::filesystem::path& archive) -> bool {
    if (!path_utils::is_file(archive)) { return false; }
    const auto listed{path_utils::read_file(sources_list(archive))};
    bool       any{false};
    for (auto line_range : std::views::split(std::string_view{listed}, '\n')) {
        const std::string_view line{line_range.begin(), line_range.end()};
        if (line.empty()) { continue; }
        const auto size_end{line.find('|')};
        const auto time_end{size_end == std::string_view::npos ? size_end
                                                               : line.find('|', size_end + 1)};
        if (time_end == std::string_view::npos) { return false; }
        if (stamp_line(stdx::string::substr(line, time_end + 1)) != line) { return false; }
        any = true;
    }
    return any;
}

// Archives nothing has linked for this long are deleted when a new one is stored
constexpr std::chrono::hours UNUSED_ARCHIVE_AGE{24 * 14};
// A hit marks its archive used at most this often
constexpr std::chrono::hours USE_MARK_INTERVAL{24};

auto mark_used(const std::filesystem::path& archive) -> void {
    std::error_code ec;
    const auto      now{std::filesystem::file_time_type::clock::now()};
    if (now - std::filesystem::last_write_time(sources_list(archive), ec) < USE_MARK_INTERVAL) {
        return;
    }
    // Pruning goes by the list's time
    std::filesystem::last_write_time(sources_list(archive), now, ec);
}

auto prune_unused(const std::filesystem::path& dir) -> void {
    std::error_code                    ec;
    const auto                         now{std::filesystem::file_time_type::clock::now()};
    std::vector<std::filesystem::path> stale;
    for (auto it{std::filesystem::directory_iterator{dir, ec}};
         !ec && it != std::filesystem::directory_iterator{};
         it.increment(ec)) {
        if (it->path().extension() != ".sources") { continue; }
        std::error_code time_ec;
        if (now - it->last_write_time(time_ec) > UNUSED_ARCHIVE_AGE && !time_ec) {
            stale.emplace_back(it->path());
        }
    }
    for (const auto& list : stale) {
        auto archive{list};
        archive.replace_extension();
        std::filesystem::remove(archive, ec);
        std::filesystem::remove(list, ec);
    }
}

// Held by the one process building an archive, so others wanting the same one wait for it
class build_lock {
  public:
    explicit build_lock(const std::filesystem::path& archive) : path_{archive} {
        path_ += ".lock";
        std::error_code ec;
        std::filesystem::create_directories(path_.parent_path(), ec);
        const auto deadline{std::chrono::steady_clock::now() + ABANDONED_AFTER};
        while (!std::filesystem::create_directory(path_, ec)) {
            // Anything but the lock being taken leaves nothing to wait for
            if (ec) { return; }
            if (std::chrono::steady_clock::now() > deadline || abandoned()) {
                std::filesystem::remove(path_, ec);
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{25});
        }
        held_ = true;
    }
    ~build_lock() {
        std::error_code ec;
        if (held_) { std::filesystem::remove(path_, ec); }
    }
    MAKE_PINNED(build_lock);

  private:
    // Longer than any build, so a lock this old was left by a process that died
    static constexpr std::chrono::minutes ABANDONED_AFTER{2};

    [[nodiscard]] auto abandoned() const -> bool {
        std::error_code ec;
        const auto      made{std::filesystem::last_write_time(path_, ec)};
        return !ec && std::filesystem::file_time_type::clock::now() - made > ABANDONED_AFTER;
    }

    std::filesystem::path path_;
    bool                  held_{false};
};

// Writes `to` through a file beside it, so nothing ever reads half of it
[[nodiscard]] auto write_atomically(const std::filesystem::path& to, auto&& write) -> bool {
    std::error_code ec;
    auto            partial{to};
    partial += fmt::format(".{:08x}.partial", std::random_device{}());
    write(partial, ec);
    if (!ec) { std::filesystem::rename(partial, to, ec); }
    if (ec) { std::filesystem::remove(partial, ec); }
    return !ec;
}

// The old list goes first and the new one last, so an archive never sits beside a stale list
auto store_cached(const std::filesystem::path&           built,
                  const std::filesystem::path&           cached,
                  gsl::span<const std::filesystem::path> sources) -> void {
    std::error_code ec;
    std::filesystem::create_directories(cached.parent_path(), ec);
    if (ec) { return; }
    std::filesystem::remove(sources_list(cached), ec);
    if (ec) { return; }
    const bool stored{write_atomically(
        cached, [&](const std::filesystem::path& partial, std::error_code& failed) {
            std::filesystem::copy_file(
                built, partial, std::filesystem::copy_options::overwrite_existing, failed);
        })};
    if (!stored) { return; }
    DISCARD(write_atomically(sources_list(cached),
                             [&](const std::filesystem::path& partial, std::error_code&) {
                                 std::ofstream out{partial, std::ios::binary};
                                 for (const auto& source : sources) {
                                     out << stamp_line(source) << '\n';
                                 }
                             }));
    prune_unused(cached.parent_path());
}

[[nodiscard]] auto build_failed(const llvm::Triple& triple, std::string_view details)
    -> codegen::diagnostic {
    return codegen::diagnostic{
        fmt::format("the compiler builtins failed to build for '{}':\n{}", triple.str(), details),
        codegen::error::COMPILER_RT_BUILD_FAILED};
}

[[nodiscard]] auto is_identifier_char(char c) -> bool {
    return std::isalnum(static_cast<u8>(c)) != 0 || c == '_' || c == '$' || c == '.';
}

// Local labels (`.LBB0_1`, Mach-O `Ltmp0`, `$` temporaries) don't start a new function
[[nodiscard]] auto is_local_label(std::string_view label) -> bool {
    return label.starts_with('.') || label.starts_with('L') || label.starts_with('$');
}

// compiler_rt's GIR, none when Sema reported errors into `diagnostics`
[[nodiscard]] auto analyze_builtins(sema::context&               ctx,
                                    mod::module_manager&         manager,
                                    const std::filesystem::path& root,
                                    std::ostream& diagnostics) -> stdx::option<gir::module_t> {
    const std::array reached{root};
    manager.parse_ahead(reached);
    const auto module{manager.try_get_file_module(root)};
    if (!module || (*module)->is_errored()) {
        manager.print_all_diagnostics(diagnostics);
        return stdx::none;
    }

    const auto cfg{sema::cfg_context::from(ctx)};
    auto       lowered{sema::astgen::lower_reachable(**module, {.cfg = cfg, .modules = manager})};

    // Each diagnostic is printed with its own module's, naming the file it is in
    const auto write{[&](sema::diagnostics list) {
        for (auto& d : list) {
            auto&             owner{d.origin()
                                        .and_then([&](const mod::module_t& m) {
                                return manager.find_file_module(m.path);
                                        })
                                        .value_or(**module)};
            sema::diagnostics single{};
            single.push_back(std::move(d));
            owner.absorb_sema_diagnostics(std::move(single));
        }
        manager.print_all_diagnostics(diagnostics);
    }};
    bool       failed{false};
    for (auto& item : lowered) {
        if (item.result.diagnostics.empty()) { continue; }
        failed = true;
        if (auto mod{manager.find_file_module(item.source->path)}) {
            mod->absorb_sema_diagnostics(std::move(item.result.diagnostics));
        }
    }

    // A module that failed to parse is skipped by lowering, but still fails the build
    if (failed || manager.any_errored()) {
        manager.print_all_diagnostics(diagnostics);
        return stdx::none;
    }

    // Only what the archive exports is analyzed
    auto out{sema::analyze(ctx, {.root = module->get(), .modules = lowered}, {.check_all = false})};
    if (!out.succeeded()) {
        write(std::move(out.diagnostics));
        return stdx::none;
    }

    return std::move(*out.gir);
}

// Builds the archive, returning the files it was built from
[[nodiscard]] auto build_archive(const std::filesystem::path&   root,
                                 const codegen::target_options& target_opts,
                                 const llvm::Triple&            triple,
                                 const std::filesystem::path&   archive)
    -> stdx::result<std::vector<std::filesystem::path>, codegen::diagnostic> {
    PROFILE_FUNCTION();
    std::ostringstream  diagnostics;
    mod::file_loader    loader;
    mod::module_manager manager{loader};
    // The builtins may use `std` like any program does
    if (const auto stdlib_path{mod::find_stdlib()}) {
        if (auto registered{manager.add_library_module("std", *stdlib_path)}; !registered) {
            return stdx::err{build_failed(
                triple,
                fmt::format("failed to register the standard library: {}",
                            registered.error().get_message().value_or("unknown error")))};
        }
    }

    // Builtins are always optimized and never panic, whatever the program being linked asks for
    auto rt_target{target_opts};
    rt_target.level = codegen::opt_level::O2;
    sema::context ctx{manager, diagnostics, false, rt_target};
    ctx.runtime_safety = false;
    ctx.build_mode     = sema::optimize_mode::RELEASE_FAST;
    codegen::backend backend{ctx};
    backend.set_library_keeps_handlers(false);

    auto gir_mod{analyze_builtins(ctx, manager, root, diagnostics)};
    if (!gir_mod) { return stdx::err{build_failed(triple, diagnostics.str())}; }

    const codegen::optimizer_options opt_opts{.level = codegen::opt_level::O2};
    const auto                       no_self_calls{
        [&](std::string_view asm_text) -> stdx::result<void, codegen::diagnostic> {
            const auto self_calls{find_self_calling_libcalls(asm_text, rt_target)};
            if (self_calls.empty()) { return {}; }
            std::string details;
            for (const auto& name : self_calls) {
                details += fmt::format(
                    "`{0}` is compiled into a call to `{0}`; implement it without the operation it "
                    "provides\n",
                    name);
            }
            return stdx::err{codegen::diagnostic{
                fmt::format(
                    "the compiler builtins for '{}' call themselves:\n{}", triple.str(), details),
                codegen::error::COMPILER_RT_BUILD_FAILED}};
        }};
    TRY(backend.emit_inspected_static_library(
        *gir_mod, rt_target, opt_opts, archive, no_self_calls));

    // Only what the build loaded can change what it makes
    std::vector<std::filesystem::path> sources;
    for (const auto& [path, mod] : manager) {
        if (path_utils::is_file(path)) { sources.emplace_back(path); }
    }
    std::ranges::sort(sources);
    return sources;
}

} // namespace

auto locate_compiler_rt(const codegen::compiler_rt_options& options)
    -> stdx::option<std::filesystem::path> {
    std::error_code ec;
    if (options.root) {
        if (std::filesystem::is_regular_file(*options.root, ec)) { return *options.root; }
        return stdx::none;
    }
    if (const auto path{get_env_path("GHOTI_COMPILER_RT")}) {
        if (std::filesystem::is_regular_file(*path, ec)) { return path; }
        return stdx::none;
    }
    return mod::find_lib_path("compiler_rt/compiler_rt.gh");
}

auto compiler_rt_imports(const std::filesystem::path&   object,
                         const codegen::target_options& target_opts)
    -> stdx::result<std::vector<std::string>, codegen::diagnostic> {
    const auto triple{codegen::resolve_target_triple(target_opts.triple_str)};
    const auto unreadable{[&](llvm::Error problem) {
        return codegen::make_codegen_err(fmt::format("failed to read object '{}': {}",
                                                     object.string(),
                                                     llvm::toString(std::move(problem))),
                                         codegen::error::OBJECT_READ_FAILED);
    }};
    auto       binary{llvm::object::createBinary(object.string())};
    if (!binary) { return unreadable(binary.takeError()); }

    std::vector<std::string> imports;
    const auto               scan{[&](const llvm::object::ObjectFile& file) {
        for (const auto& symbol : file.symbols()) {
            auto flags{symbol.getFlags()};
            if (!flags) {
                llvm::consumeError(flags.takeError());
                continue;
            }
            if ((*flags & llvm::object::SymbolRef::SF_Undefined) == 0) { continue; }
            auto name{symbol.getName()};
            if (!name) {
                llvm::consumeError(name.takeError());
                continue;
            }
            // Copied out, since an archive member's symbol table goes when the member does
            const auto source_name{
                codegen::strip_global_prefix(triple, std::string_view{name->data(), name->size()})};
            if (codegen::is_compiler_rt_symbol(triple, source_name)) {
                imports.emplace_back(source_name);
            }
        }
    }};

    // An archive's members are each searched, since any of them may be linked in
    if (const auto* file{llvm::dyn_cast<llvm::object::ObjectFile>(binary->getBinary())}) {
        scan(*file);
    } else if (const auto* archive{llvm::dyn_cast<llvm::object::Archive>(binary->getBinary())}) {
        llvm::Error problem{llvm::Error::success()};
        for (const auto& child : archive->children(problem)) {
            auto member{child.getAsBinary()};
            if (!member) {
                llvm::consumeError(member.takeError());
                continue;
            }
            if (const auto* inner{llvm::dyn_cast<llvm::object::ObjectFile>(member->get())}) {
                scan(*inner);
            }
        }
        if (problem) { return unreadable(std::move(problem)); }
    } else {
        return unreadable(llvm::createStringError("it is neither an object nor an archive"));
    }
    std::ranges::sort(imports);
    const auto duplicates{std::ranges::unique(imports)};
    imports.erase(duplicates.begin(), duplicates.end());
    return imports;
}

auto find_self_calling_libcalls(std::string_view               asm_text,
                                const codegen::target_options& target_opts)
    -> std::vector<std::string> {
    const auto               triple{codegen::resolve_target_triple(target_opts.triple_str)};
    std::vector<std::string> found;
    std::string              current;

    for (auto line_range : std::views::split(asm_text, '\n')) {
        std::string_view line{line_range.begin(), line_range.end()};
        if (line.ends_with('\r')) { line.remove_suffix(1); }
        if (line.empty()) { continue; }

        // A label at column zero starts a function unless it's a local label
        if (!std::isspace(static_cast<u8>(line.front()))) {
            const auto colon{line.find(':')};
            if (colon == std::string_view::npos) { continue; }
            auto label{stdx::string::substr(line, 0, colon)};
            if (label.size() >= 2 && label.front() == '"' && label.back() == '"') {
                label = stdx::string::substr(label, 1, label.size() - 2);
            }
            // Column-zero comments such as `# %bb.0:` end in a colon too
            if (label.empty() || !std::ranges::all_of(label, is_identifier_char)) { continue; }
            if (!is_local_label(label)) {
                current = std::string{codegen::strip_global_prefix(triple, label)};
            }
            continue;
        }

        if (current.empty() || !codegen::is_compiler_rt_symbol(triple, current)) { continue; }
        const auto first{line.find_first_not_of(" \t")};
        if (first == std::string_view::npos) { continue; }
        const auto body{stdx::string::substr(line, first)};
        // Directives and comments never call anything
        if (body.starts_with('.') || body.starts_with('#') || body.starts_with(';') ||
            body.starts_with("//")) {
            continue;
        }

        for (usize i{0}; i < body.size();) {
            if (!is_identifier_char(body[i])) {
                ++i;
                continue;
            }
            usize end{i};
            while (end < body.size() && is_identifier_char(body[end])) { ++end; }
            const auto token{
                codegen::strip_global_prefix(triple, stdx::string::substr(body, i, end - i))};
            if (token == current && !std::ranges::contains(found, current)) {
                found.emplace_back(current);
            }
            i = end;
        }
    }
    return found;
}

auto resolve_compiler_rt(const codegen::target_options&      target_opts,
                         const std::filesystem::path&        object,
                         const codegen::compiler_rt_options& options)
    -> stdx::result<stdx::option<std::filesystem::path>, codegen::diagnostic> {
    PROFILE_FUNCTION();
    if (TRY(compiler_rt_imports(object, target_opts)).empty()) { return stdx::none; }
    const auto root{locate_compiler_rt(options)};
    if (!root) { return stdx::none; }

    const auto triple{codegen::resolve_target_triple(target_opts.triple_str)};
    const auto key{memo_key(target_opts, triple, *root)};
    auto&      state{memo()};

    const std::scoped_lock lock{state.mutex};
    if (const auto it{state.entries.find(key)}; it != state.entries.end()) {
        if (it->second.error) { return stdx::err{*it->second.error}; }
        return it->second.archive;
    }

    // An archive an earlier run built from the same sources is reused as is
    archive_entry entry;
    const auto    cached{user_cache_dir().transform(
        [&](const std::filesystem::path& dir) { return dir / "compiler_rt" / cached_name(key); })};
    const auto    reuse{[&]() -> bool {
        if (!cached || !is_current(*cached)) { return false; }
        mark_used(*cached);
        entry.archive = *cached;
        return true;
    }};
    if (reuse()) { return state.entries.emplace(key, std::move(entry)).first->second.archive; }

    // Another process may be building the same archive, which is then there to reuse
    stdx::option<build_lock> building;
    if (cached) { building.emplace(*cached); }
    if (reuse()) { return state.entries.emplace(key, std::move(entry)).first->second.archive; }

    if (!state.dir) { state.dir = stdx::make_nullable_box<tempdir>("compiler_rt"); }
    const auto archive{state.dir->path / fmt::format("compiler_rt_{}.a", state.entries.size())};

    ++state.builds;
    if (auto built{build_archive(*root, target_opts, triple, archive)}; built) {
        entry.archive = archive;
        if (cached) { store_cached(archive, *cached, *built); }
    } else {
        entry.error = std::move(built.error());
    }
    const auto& stored{state.entries.emplace(key, std::move(entry)).first->second};
    if (stored.error) { return stdx::err{*stored.error}; }
    return stored.archive;
}

auto forget_compiler_rt_archives() -> void {
    auto&                  state{memo()};
    const std::scoped_lock lock{state.mutex};
    state.entries.clear();
}

auto compiler_rt_builds() noexcept -> usize {
    auto&                  state{memo()};
    const std::scoped_lock lock{state.mutex};
    return state.builds;
}

} // namespace ghoti::runtime
