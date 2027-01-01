#include "module/module.hh"

#include <algorithm>
#include <condition_variable>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <ostream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/parser.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "module/error.hh"
#include "module/parse_cache.hh"
#include "module/sema/error.hh"
#include "module/sema/side_tables.hh"
#include "module/stdlib.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "support/diagnostic_renderer.hh"
#include "support/path_utils.hh"
#include "support/source_file.hh"
#include "support/stack_thread.hh"
#include "syntax/error.hh"
#include "syntax/lexer.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::mod {

namespace {

[[nodiscard]] auto render_source_of(const module_t& mod) -> render_source {
    return {mod.path, path_utils::display(mod.path), &mod.source};
}

auto render_printable(std::ostream&               os,
                      const printable_diagnostic& diag,
                      const source_resolver&      resolve) -> void {
    const render_options options{.color = diag.in_terminal.value_or(stdx::is_tty())};
    render_diagnostic(os, diag.view, render_source_of(*diag.owner), resolve, options);
}

[[nodiscard]] auto counts_toward_limit(const printable_diagnostic& diag) -> bool {
    return diag.view.level.value_or(diagnostic_level::ERROR) == diagnostic_level::ERROR;
}

} // namespace

auto sort_diagnostics(std::vector<printable_diagnostic>& diagnostics) -> void {
    const auto key{[](const printable_diagnostic& d) {
        return std::tuple{path_utils::display(d.owner->path),
                          d.view.location(),
                          d.view.error_name,
                          d.view.message};
    }};
    std::ranges::stable_sort(diagnostics, [&key](const auto& a, const auto& b) {
        const auto [a_path, a_at, a_code, a_message]{key(a)};
        const auto [b_path, b_at, b_code, b_message]{key(b)};
        if (a_path != b_path) { return a_path < b_path; }
        if (a_at != b_at) { return !a_at || (b_at && *a_at < *b_at); }
        if (a_code != b_code) { return a_code < b_code; }
        return a_message < b_message;
    });
}

auto module_t::tokens() const -> gsl::span<const syntax::token_t> {
    std::call_once(lexed_->once, [&] {
        PROFILE_SCOPE("Lex a module's tokens");
        syntax::lexer lexer{std::string_view{source}};
        for (auto token{lexer.advance()}; token.type != syntax::token_type_t::END;
             token = lexer.advance()) {
            lexed_->tokens.emplace_back(token);
        }
    });
    return lexed_->tokens;
}

auto module_t::source_of(ast::node_id id) const -> std::string_view {
    return source_between(ast.location_of(id), ast.end_location_of(id));
}

auto module_t::source_of(ast::explicit_type_id id) const -> std::string_view {
    return source_between(ast.location_of(id), ast.end_location_of(id));
}

auto module_t::source_between(source_location from, source_location to) const -> std::string_view {
    const std::string_view text{source};
    const auto             start{source.offset_of(from)};
    const auto             end{source.offset_of(to)};
    return start < end ? stdx::string::substr(text, start, end - start) : std::string_view{};
}

auto module_t::printable_diagnostics() const -> std::vector<printable_diagnostic> {
    std::vector<printable_diagnostic> out;
    diagnostics.visit([](const stdx::monostate&) -> void {},
                      [this, &out](const auto& list) -> void {
                          for (const auto& diag : list) {
                              const auto& owner{diag.origin().value_or(*this)};
                              // The module the error points into may already report it itself
                              if (&owner != this && owner.reports(diag)) { continue; }
                              out.emplace_back<printable_diagnostic>(
                                  {&owner, diag.to_formattable(), list.get_terminal_status()});
                          }
                      });
    // A recovered module's semantic errors took the place of its syntax errors, which still print
    if (diagnostics.is<sema::diagnostics>()) {
        for (const auto& diag : parse_diagnostics) {
            out.emplace_back<printable_diagnostic>({this, diag.to_formattable(), stdx::none});
        }
    }
    return out;
}

auto module_t::printable_warnings() const -> std::vector<printable_diagnostic> {
    std::vector<printable_diagnostic> out;
    for (const auto& warning : warnings) {
        out.emplace_back<printable_diagnostic>(
            {this, warning.to_formattable(), warnings.get_terminal_status()});
    }
    return out;
}

auto module_t::print_diagnostics(std::ostream& os) const -> void {
    PROFILE_FUNCTION();
    if (is_ok()) { return; }
    auto pending{printable_diagnostics()};
    sort_diagnostics(pending);
    for (const auto& diag : pending) {
        render_printable(os, diag, {});
        os << "\n";
    }
}

auto module_manager::try_get_file_module(const std::filesystem::path& path,
                                         const std::filesystem::path& parent_path)
    -> stdx::result<gsl::not_null<module_t*>, diagnostic> {
    PROFILE_FUNCTION();
    ASSERT((parent_path.empty() || parent_path.is_absolute()) &&
           "Parent path must be absolute or empty");
    // An absolute path names its file directly; a relative one is resolved from the importer
    const auto requested{parent_path.empty() || path.is_absolute() ? path : parent_path / path};
    const auto normalized{loader_.normalize(requested)};
    if (!normalized) { return make_mod_err(normalized.error()); }
    return try_get(*normalized);
}

auto module_manager::try_revise_file_module(const std::filesystem::path& path)
    -> stdx::result<gsl::not_null<module_t*>, diagnostic> {
    const auto normalized{loader_.normalize(path)};
    if (!normalized) { return make_mod_err(normalized.error()); }
    revised_.try_emplace(*normalized);
    return try_get(*normalized);
}

auto module_manager::set_packages(std::vector<package_scope> packages) -> void {
    packages_ = std::move(packages);
    // Compared against module paths, which are canonical
    std::error_code ec;
    for (auto& each : packages_) {
        each.root = std::filesystem::weakly_canonical(each.root, ec);
        for (auto& [name, path] : each.imports) {
            if (auto normalized{loader_.normalize(path)}) { path = std::move(*normalized); }
        }
        for (auto* paths : {&each.root_files, &each.read_before}) {
            for (auto& path : *paths) {
                if (auto normalized{loader_.normalize(path)}) { path = std::move(*normalized); }
            }
        }
        if (each.root_file) {
            if (auto normalized{loader_.normalize(*each.root_file)}) {
                each.root_file = std::move(*normalized);
            }
        }
        for (auto& folder : each.folders) {
            folder = std::filesystem::weakly_canonical(folder, ec);
        }
    }
}

auto module_manager::package_of(const std::filesystem::path& path) const
    -> stdx::option<const package_scope&> {
    // Whether every part of `root` leads `path`
    const auto holds{[&](const std::filesystem::path& root) {
        auto part{path.begin()};
        for (const auto& each : root) {
            if (part == path.end() || *part != each) { return false; }
            ++part;
        }
        return true;
    }};

    stdx::option<const package_scope&> innermost;
    usize                              depth{0};
    const auto consider{[&](const package_scope& scope, const std::filesystem::path& folder) {
        const auto length{folder.native().size()};
        if ((innermost && length <= depth) || !holds(folder)) { return; }
        innermost.emplace(scope);
        depth = length;
    }};
    for (const auto& each : packages_) {
        consider(each, each.root);
        for (const auto& folder : each.folders) { consider(each, folder); }
    }
    if (!innermost && parent_) { return std::as_const(*parent_).package_of(path); }
    return innermost;
}

auto module_manager::named_library(std::string_view             name,
                                   const std::filesystem::path& importer_dir) const
    -> stdx::option<const std::filesystem::path&> {
    // What the importing package names a dependency comes first, so two packages may differ
    if (const auto scope{importer_dir.empty() ? stdx::none : package_of(importer_dir)}) {
        const auto named{std::ranges::find(
            scope->imports, name, &std::pair<std::string, std::filesystem::path>::first)};
        if (named != scope->imports.end()) { return named->second; }
    }
    return library_path(name);
}

auto module_manager::directory_module(std::string_view             name,
                                      const std::filesystem::path& importer_dir) const
    -> stdx::option<std::filesystem::path> {
    auto path{loader_.normalize(importer_dir / name / path_utils::DIRECTORY_MODULE)};
    if (!path || !loader_.holds(*path)) { return stdx::none; }
    return std::move(*path);
}

auto module_manager::holds_library(const std::filesystem::path& folder) const -> bool {
    const auto in_folder{[&](const auto& named) { return named.second.parent_path() == folder; }};
    if (std::ranges::any_of(module_lut_, in_folder)) { return true; }
    return parent_ && std::as_const(*parent_).holds_library(folder);
}

auto module_manager::library_folder(const std::filesystem::path& path) const
    -> stdx::option<std::filesystem::path> {
    auto folder{path.parent_path()};
    while (!holds_library(folder)) {
        auto above{folder.parent_path()};
        if (above == folder) { return stdx::none; }
        folder = std::move(above);
    }
    return folder;
}

auto module_manager::library_root(const std::filesystem::path& folder) const
    -> stdx::option<std::filesystem::path> {
    stdx::option<std::filesystem::path> root;
    bool                                several{false};
    for (stdx::option<const module_manager&> layer{*this}; layer; layer = layer->parent_) {
        for (const auto& [name, path] : layer->module_lut_) {
            if (path.parent_path() != folder || (root && *root == path)) { continue; }
            if (path.filename() == path_utils::DIRECTORY_MODULE) { return path; }
            several = several || root;
            root.emplace(path);
        }
    }
    // Two libraries side by side are each a root of the folder, so neither is
    if (several) { return stdx::none; }
    return root;
}

auto module_manager::package_root(const std::filesystem::path& importer_dir) const
    -> stdx::result<std::filesystem::path, diagnostic> {
    const auto refuse{[&](std::string message) {
        if (directory_module(PACKAGE_IMPORT, importer_dir)) {
            fmt::format_to(std::back_inserter(message),
                           "; the folder beside this file is imported as \"{0}/{1}\"",
                           PACKAGE_IMPORT,
                           path_utils::DIRECTORY_MODULE);
        }
        return make_mod_err(std::move(message), error::NO_PACKAGE_ROOT);
    }};
    if (const auto scope{package_of(importer_dir)}) {
        if (scope->root_file) { return *scope->root_file; }
        return refuse(scope->no_root_file);
    }
    const auto folder{library_folder(importer_dir / path_utils::DIRECTORY_MODULE)};
    if (!folder) {
        return refuse(fmt::format("'import {};' gives the root of the package a file is in, and "
                                  "this file is in none: there is no 'ghoti.gh' at or above it",
                                  PACKAGE_IMPORT));
    }
    if (auto root{library_root(*folder)}) { return std::move(*root); }
    return refuse(fmt::format("Several libraries have their root in '{}', so there is no one "
                              "file for 'import {};' to give",
                              folder->generic_string(),
                              PACKAGE_IMPORT));
}

auto module_manager::module_folder(const std::filesystem::path& path) const
    -> stdx::option<std::filesystem::path> {
    const auto package{package_of(path)};
    auto       folder{path.parent_path()};
    while (true) {
        const auto roots_here{
            [&](const std::filesystem::path& root) { return root.parent_path() == folder; }};
        if (loader_.holds(folder / path_utils::DIRECTORY_MODULE) || holds_library(folder) ||
            (package && std::ranges::any_of(package->root_files, roots_here))) {
            return folder;
        }
        auto above{folder.parent_path()};
        if (above == folder || (package && folder == package->root)) { return stdx::none; }
        folder = std::move(above);
    }
}

auto module_manager::is_same_package(const module_t& a, const module_t& b) const -> bool {
    const auto of_a{package_of(a.path)};
    const auto of_b{package_of(b.path)};
    if (of_a || of_b) { return of_a && of_b && of_a->root == of_b->root; }
    return library_folder(a.path) == library_folder(b.path);
}

auto module_manager::reaches(ast::access_level level,
                             const module_t&   owner,
                             const module_t&   from) const -> bool {
    if (level == ast::access_level::EVERYWHERE || is_same_module(owner, from)) { return true; }
    if (level == ast::access_level::PACKAGE) { return is_same_package(owner, from); }
    if (level == ast::access_level::FILE) { return false; }
    const auto folder{module_folder(owner.path)};
    return folder && (folder->empty() || path_utils::is_within(from.path, *folder));
}

auto module_manager::looks_beside_first(std::string_view             name,
                                        const std::filesystem::path& importer_dir) const -> bool {
    if (name == "std" || name == "core" || name == "build") { return false; }
    const auto root{library_path("std")};
    return root && path_utils::is_within(importer_dir, root->parent_path());
}

auto module_manager::hidden_module(std::string_view             name,
                                   const std::filesystem::path& importer_dir) const
    -> stdx::option<std::filesystem::path> {
    stdx::option<std::filesystem::path> library;
    if (name == PACKAGE_IMPORT) {
        if (auto root{package_root(importer_dir)}) { library.emplace(std::move(*root)); }
    } else if (const auto named{named_library(name, importer_dir)}) {
        library.emplace(*named);
    }
    if (!library || looks_beside_first(name, importer_dir)) { return stdx::none; }
    auto beside{directory_module(name, importer_dir)};
    if (beside && *beside == *library) { return stdx::none; }
    return beside;
}

auto module_manager::try_get_library_module(std::string_view             name,
                                            const std::filesystem::path& importer_dir)
    -> stdx::result<gsl::not_null<module_t*>, diagnostic> {
    PROFILE_FUNCTION();
    if (name == PACKAGE_IMPORT) { return try_get(TRY(package_root(importer_dir))); }
    const bool beside_first{looks_beside_first(name, importer_dir)};
    if (beside_first) {
        if (const auto beside{directory_module(name, importer_dir)}) { return try_get(*beside); }
    }
    if (const auto library{named_library(name, importer_dir)}) { return try_get(*library); }

    // `core` and `build` ship with the compiler, so every program can import them unregistered
    if (name == "core" || name == "build") {
        if (const auto shipped{name == "core" ? find_core() : find_build()}) {
            TRY(add_library_module(name, *shipped));
            return try_get(*library_path(name));
        }
    }
    if (const auto beside{directory_module(name, importer_dir)}) { return try_get(*beside); }
    return make_mod_err(fmt::format("Unknown module '{0}': there is no library of that name, and "
                                    "no '{0}/{1}' beside the importing file",
                                    name,
                                    path_utils::DIRECTORY_MODULE),
                        error::MODULE_DOES_NOT_EXIST);
}

auto module_manager::try_get_c_header_module(const std::filesystem::path& header,
                                             const std::filesystem::path& parent_path,
                                             std::string_view             library)
    -> stdx::result<gsl::not_null<module_t*>, diagnostic> {
    PROFILE_FUNCTION();
    for (stdx::option<module_manager&> layer{*this}; layer; layer = layer->parent_) {
        if (!layer->c_headers_) { continue; }
        const auto translated{TRY(layer->c_headers_->translated(header, parent_path, library))};
        // Modules are kept by their canonical path, which the cache's isn't through a symlink
        const auto normalized{loader_.normalize(translated)};
        if (!normalized) { return make_mod_err(normalized.error()); }
        c_header_paths_.insert_or_assign((parent_path / header).lexically_normal(), *normalized);
        return try_get(*normalized);
    }
    return make_mod_err("A C header can't be imported here: nothing in this build reads C",
                        error::C_HEADER_UNAVAILABLE);
}

auto module_manager::find_loaded_c_header(const std::filesystem::path& header,
                                          const std::filesystem::path& parent_path) const
    -> stdx::option<const module_t&> {
    const auto named{(parent_path / header).lexically_normal()};
    for (stdx::option<const module_manager&> layer{*this}; layer; layer = layer->parent_) {
        if (const auto found{layer->c_header_paths_.find(named)};
            found != layer->c_header_paths_.end()) {
            return find_loaded(found->second);
        }
    }
    return stdx::none;
}

auto module_manager::try_get_import(const module_t& from, const ast::import_stmt& import)
    -> stdx::result<gsl::not_null<module_t*>, diagnostic> {
    const auto& ast{from.ast};
    const auto& parent_path{from.parent_path};
    if (const auto file{ast.get_as_opt<ast::string_expr>(import.payload)}) {
        if (import.is_c_header) {
            return try_get_c_header_module(file->value, parent_path, import.library(ast));
        }
        return try_get_file_module(file->value, parent_path);
    }
    const auto name{ast.get_as<ast::identifier_expr>(import.payload).name};
    if (name == PACKAGE_IMPORT) {
        const auto scope{package_of(from.path)};
        if (scope && std::ranges::contains(scope->read_before, from.path)) {
            return make_mod_err(
                fmt::format("'{}' is read before its package is built, so it can't import it",
                            from.path.filename().string()),
                error::NO_PACKAGE_ROOT);
        }
    }
    return try_get_library_module(name, parent_path);
}

auto module_manager::find_import(const module_t& from, const ast::import_stmt& import) const
    -> stdx::option<const module_t&> {
    if (const auto file{from.ast.get_as_opt<ast::string_expr>(import.payload)}) {
        if (import.is_c_header) { return find_loaded_c_header(file->value, from.parent_path); }
        return find_loaded((from.parent_path / file->value).lexically_normal());
    }
    const auto library{from.ast.get_as_opt<ast::identifier_expr>(import.payload)};
    return library ? find_loaded_library_module(library->name, from.parent_path) : stdx::none;
}

auto module_manager::library_path(std::string_view name) const
    -> stdx::option<const std::filesystem::path&> {
    if (const auto it{module_lut_.find(name)}; it != module_lut_.end()) { return it->second; }
    if (parent_) { return parent_->library_path(name); }
    return stdx::none;
}

auto module_manager::held(const std::filesystem::path& path,
                          const std::filesystem::path& normalized) -> stdx::option<module_t&> {
    const auto loaded{modules_.find(normalized)};
    if (loaded != modules_.end()) { return *loaded->second; }

    // `builtin` and the start module are kept apart, but their errors still need an owner
    for (const auto special : special_modules()) {
        if (special && (special->path == path || special->path == normalized)) { return special; }
    }
    if (parent_) { return parent_->held(path, normalized); }
    return stdx::none;
}

auto module_manager::owns(const module_t& mod) const noexcept -> bool {
    for (const auto special : special_modules()) {
        if (special && special.get() == &mod) { return true; }
    }
    const auto loaded{modules_.find(mod.path)};
    return loaded != modules_.end() && loaded->second.get() == &mod;
}

auto module_manager::find_file_module(const std::filesystem::path& path)
    -> stdx::option<module_t&> {
    const auto normalized{loader_.normalize(path)};
    if (!normalized) { return stdx::none; }
    return held(path, *normalized);
}

auto module_manager::find_loaded_library_module(std::string_view name) -> stdx::option<module_t&> {
    const auto path{library_path(name)};
    if (!path) { return stdx::none; }
    for (stdx::option<module_manager&> layer{*this}; layer; layer = layer->parent_) {
        const auto loaded{layer->modules_.find(*path)};
        if (loaded != layer->modules_.end()) { return *loaded->second; }
    }
    return stdx::none;
}

auto module_manager::find_loaded_library_module(std::string_view name) const
    -> stdx::option<const module_t&> {
    const auto path{library_path(name)};
    if (!path) { return stdx::none; }
    return find_loaded(*path);
}

auto module_manager::find_loaded_library_module(std::string_view             name,
                                                const std::filesystem::path& importer_dir) const
    -> stdx::option<const module_t&> {
    if (name == PACKAGE_IMPORT) {
        const auto root{package_root(importer_dir)};
        return root ? find_loaded(*root) : stdx::none;
    }
    const bool beside_first{looks_beside_first(name, importer_dir)};
    if (const auto library{beside_first ? stdx::none : named_library(name, importer_dir)}) {
        return find_loaded(*library);
    }
    if (const auto beside{directory_module(name, importer_dir)}) { return find_loaded(*beside); }
    return find_loaded_library_module(name);
}

auto module_manager::in_library(std::string_view name, const std::filesystem::path& path) const
    -> bool {
    const auto root{library_path(name)};
    if (!root) { return false; }
    const auto rel{path.lexically_relative(root->parent_path())};
    return !rel.empty() && *rel.begin() != "..";
}

auto module_manager::add_library_module(std::string_view name, const std::filesystem::path& path)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    if (name == PACKAGE_IMPORT) {
        return make_mod_err(fmt::format("'import {0};' always gives a file its own package, so no "
                                        "library can be named '{0}'",
                                        PACKAGE_IMPORT),
                            error::RESERVED_MODULE_NAME);
    }
    const auto normalized{loader_.normalize(path)};
    if (!normalized) { return make_mod_err(normalized.error()); }

    if (const auto registered{library_path(name)}) {
        if (*registered == *normalized) { return {}; }
        return make_mod_err(fmt::format("Attempt to add duplicate module '{}' from path '{}' "
                                        "which already exists at path '{}'",
                                        name,
                                        path.string(),
                                        registered->string()),
                            error::MODULE_ALREADY_EXISTS);
    }

    module_lut_.emplace(name, *normalized);
    return {};
}

auto module_manager::find_loaded(const std::filesystem::path& path) const
    -> stdx::option<const module_t&> {
    if (const auto it{modules_.find(path)}; it != modules_.end()) { return *it->second; }
    for (const auto special : special_modules()) {
        if (special && special->path == path) { return *special; }
    }
    if (parent_) { return std::as_const(*parent_).find_loaded(path); }
    return stdx::none;
}

auto module_manager::print_all_warnings(std::ostream& os) const -> void {
    std::vector<printable_diagnostic> pending;
    for (const auto& [path, mod] : modules_) {
        auto warnings{mod->printable_warnings()};
        pending.insert(pending.end(), warnings.begin(), warnings.end());
    }
    sort_diagnostics(pending);
    const source_resolver resolve{[this](const std::filesystem::path& path) {
        return find_loaded(path).transform(render_source_of);
    }};
    for (const auto& warning : pending) {
        render_printable(os, warning, resolve);
        os << "\n";
    }
}

auto module_manager::take_unprinted(const module_t& mod) const
    -> std::vector<printable_diagnostic> {
    if (!mod.is_poisoned() && !mod.is_errored()) { return {}; }
    if (!printed_diagnostics_.insert(&mod).second) { return {}; }
    return mod.printable_diagnostics();
}

auto module_manager::print_limited(std::vector<printable_diagnostic>&& pending,
                                   std::ostream&                       os) const -> void {
    sort_diagnostics(pending);
    const source_resolver resolve{[this](const std::filesystem::path& path) {
        return find_loaded(path).transform(render_source_of);
    }};

    usize hidden{0};
    for (const auto& diag : pending) {
        if (counts_toward_limit(diag)) {
            if (error_limit_ && errors_printed_ >= *error_limit_) {
                hidden += 1;
                continue;
            }
            errors_printed_ += 1;
        }
        render_printable(os, diag, resolve);
        os << "\n";
    }
    if (hidden > 0) {
        fmt::println(os, "{} more error{} not shown", hidden, hidden == 1 ? "" : "s");
    }
}

auto module_manager::print_all_diagnostics(std::ostream& os) const -> void {
    std::vector<printable_diagnostic> pending;
    const auto                        take{[&](const module_t& mod) {
        auto taken{take_unprinted(mod)};
        pending.insert(pending.end(), taken.begin(), taken.end());
    }};
    for (const auto& [path, mod] : modules_) { take(*mod); }
    // An error inside an emitted `builtin` declaration is attributed to `builtin` itself
    if (builtin_module_) { take(*builtin_module_); }
    if (start_module_) { take(*start_module_); }
    print_limited(std::move(pending), os);
}

auto module_manager::fail_recovered() noexcept -> bool {
    bool       any{false};
    const auto fail{[&](module_t& mod) {
        if (mod.parse_diagnostics.empty()) { return; }
        any = true;
        if (mod.is_ok()) { mod.state = module_state::ERRORED; }
    }};
    for (auto& [path, mod] : modules_) { fail(*mod); }
    if (start_module_) { fail(*start_module_); }
    return any;
}

auto module_manager::any_errored() const noexcept -> bool {
    // This is necessary as the module itself is lazily checked
    for (const auto& [path, mod] : modules_) {
        if (mod->is_poisoned() || mod->is_errored()) { return true; }
    }
    if (start_module_ && (start_module_->is_poisoned() || start_module_->is_errored())) {
        return true;
    }
    return builtin_module_ && (builtin_module_->is_poisoned() || builtin_module_->is_errored());
}

namespace {

// What a module records of the parse that made it
auto settle_parsed(module_t& mod, syntax::diagnostics diagnostics) -> void {
    mod.sema_side_tables.resize(mod.ast.get_pool_sizes());
    mod.parse_diagnostics.reserve(diagnostics.size());
    for (const auto& d : diagnostics) { mod.parse_diagnostics.emplace_back(d.snapshot()); }
    mod.state       = diagnostics.empty() ? module_state::PARSED : module_state::ERRORED;
    mod.diagnostics = std::move(diagnostics);
}

// The files being parsed ahead: workers take a path, parse it and add the paths it imports
class ahead_queue {
  public:
    // Whether `path` is new, in which case it is now waiting
    auto add(std::filesystem::path path) -> void {
        const std::scoped_lock held{lock_};
        if (!seen_.insert(path).second) { return; }
        waiting_.emplace_back(std::move(path));
        ready_.notify_one();
    }

    // The next path, or none once nothing waits and no worker can add more
    [[nodiscard]] auto take() -> stdx::option<std::filesystem::path> {
        std::unique_lock held{lock_};
        ready_.wait(held, [&] { return !waiting_.empty() || working_ == 0; });
        if (waiting_.empty()) {
            ready_.notify_all();
            return stdx::none;
        }
        auto path{std::move(waiting_.back())};
        waiting_.pop_back();
        ++working_;
        return path;
    }

    auto finish(stdx::nullable_box<module_t> parsed) -> void {
        const std::scoped_lock held{lock_};
        if (parsed) { done_.emplace_back(std::move(parsed)); }
        --working_;
        ready_.notify_all();
    }

    [[nodiscard]] auto results() -> std::vector<stdx::nullable_box<module_t>>& { return done_; }

  private:
    std::mutex                                          lock_;
    std::condition_variable                             ready_;
    std::vector<std::filesystem::path>                  waiting_;
    ankerl::unordered_dense::set<std::filesystem::path> seen_;
    std::vector<stdx::nullable_box<module_t>>           done_;
    usize                                               working_{0};
};

} // namespace

auto module_manager::parse_ahead(gsl::span<const std::filesystem::path> roots) -> void {
    PROFILE_FUNCTION();
    // A cached parse or a parent's module is found before anything parsed here would be
    if (parse_cache_ || parent_) { return; }

    ahead_queue queue;
    for (const auto& root : roots) {
        if (const auto normalized{loader_.normalize(root)};
            normalized && !modules_.contains(*normalized)) {
            queue.add(*normalized);
        }
    }

    std::mutex arenas_lock;
    const auto work{[&](const std::stop_token&) {
        auto       arena{stdx::make_box<ghoti::arena>()};
        const auto keep{gsl::finally([&] {
            const std::scoped_lock held{arenas_lock};
            ahead_arenas_.emplace_back(std::move(arena));
        })};
        while (auto path{queue.take()}) {
            stdx::nullable_box<module_t> parsed;
            // A file that can't be read is left for the load that reports it
            if (auto source{loader_.load(*path)}) {
                parsed = stdx::make_nullable_box<module_t>(
                    *path, path->parent_path(), source_file{std::move(*source)});
                settle_parsed(*parsed,
                              parse_source(parsed->source, parsed->ast, *arena, syntax_recovery_));
                for (const auto id : parsed->ast.nodes_of<ast::import_stmt>()) {
                    // A C header is no ghoti module to parse ahead of its importer
                    if (parsed->ast.get_as<ast::import_stmt>(id).is_c_header) { continue; }
                    const auto payload{parsed->ast.get_as<ast::import_stmt>(id).payload};
                    if (const auto file{parsed->ast.get_as_opt<ast::string_expr>(payload)}) {
                        const std::filesystem::path written{file->value};
                        const auto                  named{loader_.normalize(
                            written.is_absolute() ? written : parsed->parent_path / written)};
                        if (named) { queue.add(*named); }
                    } else {
                        const auto name{parsed->ast.get_as<ast::identifier_expr>(payload).name};
                        if (name == PACKAGE_IMPORT) {
                            if (auto root{package_root(parsed->parent_path)}) {
                                queue.add(std::move(*root));
                            }
                            continue;
                        }
                        const auto library{looks_beside_first(name, parsed->parent_path)
                                               ? stdx::none
                                               : named_library(name, parsed->parent_path)};
                        if (library) {
                            queue.add(*library);
                        } else if (const auto beside{directory_module(name, parsed->parent_path)}) {
                            queue.add(*beside);
                        }
                    }
                }
            }
            queue.finish(std::move(parsed));
        }
    }};

    // Parsing a file is short, so more threads than this only wait on the queue
    constexpr usize MAX_WORKERS{8};
    const auto      workers{std::clamp<usize>(std::thread::hardware_concurrency(), 1, MAX_WORKERS)};
    {
        std::vector<stdx::box<stack_thread>> threads;
        for (usize i{0}; i < workers; ++i) {
            threads.emplace_back(stdx::make_box<stack_thread>(work));
        }
    }

    for (auto& parsed : queue.results()) {
        auto path{parsed->path};
        ahead_.emplace(std::move(path), stdx::box<module_t>{parsed.release()});
    }
}

auto module_manager::try_get(const std::filesystem::path& path)
    -> stdx::result<gsl::not_null<module_t*>, diagnostic> {
    // Prevent re-parsing by checking the map, safe as pointers are stable
    PROFILE_FUNCTION();
    if (const auto it{modules_.find(path)}; it != modules_.end()) { return it->second.get(); }
    // A parent's module is the one every layer over it uses
    if (parent_ && !revised_.contains(path)) {
        if (const auto above{parent_->held(path, path)}) { return above.get(); }
    }

    // A disk file unchanged since it was parsed isn't read again
    const auto stamp{parse_cache_ ? loader_.stamp_of(path) : stdx::none};
    auto       cached{stamp ? parse_cache_->find(path, *stamp) : stdx::none};

    stdx::box<module_t> mod;
    syntax::diagnostics diagnostics;
    if (parse_cache_) {
        auto parsed{cached ? std::move(*cached)
                           : parse_cache_->get(path, TRY(loader_.load(path)), stamp)};
        mod = stdx::make_box<module_t>(
            path, path.parent_path(), source_file{std::string_view{parsed->source}});
        mod->ast    = parsed->ast.borrow(*arena_);
        diagnostics = parsed->diagnostics.create_new();
        for (const auto& d : parsed->diagnostics) { diagnostics.emplace_back(d); }
        mod->parsed_from = std::move(parsed);
    } else if (const auto parsed{ahead_.find(path)}; parsed != ahead_.end()) {
        mod = std::move(parsed->second);
        ahead_.erase(parsed);
        mod->is_start = is_start_path(path);
        const gsl::not_null<module_t*> ready{mod.get()};
        modules_.emplace(path, std::move(mod));
        return ready;
    } else {
        auto source{TRY(loader_.load(path))};
        mod = stdx::make_box<module_t>(path, path.parent_path(), source_file{std::move(source)});
        diagnostics = parse_source(mod->source, mod->ast, *arena_, syntax_recovery_);
    }

    settle_parsed(*mod, std::move(diagnostics));
    mod->is_start = is_start_path(path);

    const gsl::not_null<module_t*> ptr{mod.get()};
    modules_.emplace(path, std::move(mod));
    return ptr;
}

auto module_manager::get_or_create_builtin_module(std::string_view source) -> module_t& {
    PROFILE_FUNCTION();
    if (has_builtin_module()) { return builtin_module(); }

    builtin_module_ = stdx::make_nullable_box<module_t>(std::filesystem::path{"<builtin>"},
                                                        std::filesystem::path{},
                                                        source_file{std::string{source}});
    ast::parser p{builtin_module_->source};
    p.enable_desugaring();
    const auto diagnostics{p.consume(builtin_module_->ast, *arena_)};
    VERIFY(diagnostics.empty(), "the compiler-provided target-fact enum source must parse cleanly");

    builtin_module_->sema_side_tables.resize(builtin_module_->ast.get_pool_sizes());
    builtin_module_->state = module_state::PARSED;
    return *builtin_module_;
}

auto module_manager::is_start_path(const std::filesystem::path& path) -> bool {
    if (!start_path_) { start_path_.emplace(find_start()); }
    if (!*start_path_) { return false; }
    // Only a file of the same name is worth opening both to compare
    if (path.filename() != (*start_path_)->filename()) { return false; }
    std::error_code ec;
    return std::filesystem::equivalent(path, **start_path_, ec) && !ec;
}

auto module_manager::get_or_create_start_module(const std::filesystem::path& path,
                                                std::string_view             source) -> module_t& {
    PROFILE_FUNCTION();
    for (stdx::option<module_manager&> layer{*this}; layer; layer = layer->parent_) {
        if (layer->start_module_) { return *layer->start_module_; }
    }

    start_module_ = stdx::make_nullable_box<module_t>(
        path, path.parent_path(), source_file{std::string{source}});
    ast::parser p{start_module_->source};
    p.enable_desugaring();
    auto diagnostics{p.consume(start_module_->ast, *arena_)};

    start_module_->sema_side_tables.resize(start_module_->ast.get_pool_sizes());
    start_module_->parse_diagnostics.reserve(diagnostics.size());
    for (const auto& d : diagnostics) {
        start_module_->parse_diagnostics.emplace_back(d.snapshot());
    }
    start_module_->state       = diagnostics.empty() ? module_state::PARSED : module_state::ERRORED;
    start_module_->diagnostics = std::move(diagnostics);
    start_module_->is_start    = true;
    return *start_module_;
}

} // namespace ghoti::mod
